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
- `benchmark_tlb` applies `madvise(..., MADV_NOHUGEPAGE)` on the 4 KiB arm so Transparent Huge Pages cannot confound the baseline.
- `benchmark_allocations` prints the empty timer floor (`rdtsc + lfence .. rdtscp + lfence`) explicitly rather than hiding overhead.

---

## 2. How to Reproduce

```bash
cmake -S . -B build-release -DCMAKE_BUILD_TYPE=Release
cmake --build build-release

# Allocator overhead (ordinary memory, pinned to core 3)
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

> **Important:** All values below **include** the `51`-cycle (`17.0 ns`) empty timer floor (`rdtsc + lfence .. rdtscp + lfence`).

### Timer Overhead Floor
| Measurement | p50 (c) | p50 (ns) | p99 (c) | p99.9 (c) | p99.99 (c) | max (c) |
|---|---:|---:|---:|---:|---:|---:|
| empty pair (baseline floor) | 51 | 17.0 | 54 | 54 | 54 | 19,248 |

### Scenario A — Bump Allocation (64 B, align 64, pre-allocated 16 MiB, 100k samples)
| Allocator | p50 (c) | p50 (ns) | p99 (c) | p99.9 (c) | p99.99 (c) | max (c) |
|---|---:|---:|---:|---:|---:|---:|
| `MonotonicArena::allocate` | **51** | **17.0** | 66 | 69 | 69 | 50,172 |
| `std::pmr::monotonic_buffer_resource` | 57 | 19.0 | 72 | 72 | 28,791 | 47,943 |
| `std::malloc(64)` *(alloc only)* | 90 | 30.1 | 2,982 | 6,426 | 12,999 | 337,800 |

### Scenario B — Fixed-Size Alloc + Free Churn (64 B, 1,024 live window, 100k samples)
| Allocator | p50 (c) | p50 (ns) | p99 (c) | p99.9 (c) | p99.99 (c) | max (c) |
|---|---:|---:|---:|---:|---:|---:|
| `FixedBlockPool` (index free+alloc) | **54** | **18.0** | 57 | 69 | 210 | 37,248 |
| `FixedBlockPool` (ptr free+alloc) | **54** | **18.0** | 60 | 72 | 72 | 56,226 |
| `std::pmr::unsynchronized_pool_resource` | 192 | 64.1 | 220 | 276 | 28,983 | 50,364 |
| `std::free + std::malloc(64)` | 72 | 24.1 | 84 | 141 | 150 | 9,330 |

### Scenario C — Cache-Cold Single Alloc (`_mm_clflush` allocator line first, 20k samples)
| Allocator | p50 (c) | p50 (ns) | p99 (c) | p99.9 (c) | p99.99 (c) | max (c) |
|---|---:|---:|---:|---:|---:|---:|
| `MonotonicArena` (cold) | 237 | 79.2 | 972 | 1,560 | 6,120 | 7,569 |
| `FixedBlockPool` (cold) | 237 | 79.2 | 942 | 1,563 | 8,361 | 29,887 |

### Honest Takeaways (Allocators)
1. **`MonotonicArena` sits essentially on the 51-cycle timer floor** (~0–3 cycles above floor at p50), with flat p99/p99.9 (`66`/`69` c).
2. **`FixedBlockPool` index API ties the pointer API (`54 c` vs `54 c`)**: the `uint32_t` index math is hidden by superscalar execution, so relocatable 4-byte links cost nothing here.
3. **Modern glibc `malloc`/`free` is fast in steady-state `tcache` churn** (`72 c` p50, ~21 c above floor) — proving the "malloc always uses a global lock" myth false. It only blows up on tail latency when growing the heap without freeing (Scenario A p99 = `2,982 c`, max = `337,800 c` / ~113 µs).
4. **`std::pmr::unsynchronized_pool_resource` is substantially slower** (`192 c` p50, ~141 c above floor) due to virtual dispatch and generic pool bookkeeping.
5. **Cold-cache allocations pay ~186 cycles (~62 ns) above the hot path** — illustrating why tight hot-loop microbenchmarks alone can look overly flattering for sporadic trading signals.
6. *Note on `max` spikes (`~30k–56k c`):* Even pinned to core `3` with `performance` governor, non-isolated cores (`isolcpus` / `nohz_full` not set) still take occasional timer ticks / OS interrupts.

---

## 4. Page-Size / dTLB Sweep (`benchmark_tlb`)

Workload: randomized single-cycle 64-byte pointer-chase (5,000,000 hops; defeats hardware prefetching). 4 KiB baseline uses `MADV_NOHUGEPAGE`.

| Working Set (KiB) | 4 KiB (`ns/hop`) | 2 MiB HugeTLB (`ns/hop`) | Speedup | Hardware regime (Haswell i5-4430) |
|---:|---:|---:|---:|---|
| 64 | 4.28 | 4.36 | **0.98×** | Fits in L2 cache & both L1 dTLBs — no huge-page win |
| 128 | 4.26 | 4.13 | 1.03× | Fits in L2 cache & both L1 dTLBs |
| 256 | 6.50 | 4.31 | **1.51×** | Hits 4 KiB L1 dTLB limit (`64 × 4 KiB = 256 KiB`) |
| 512 | 13.15 | 12.31 | 1.07× | Hits L3 cache; 4 KiB falls back to L2 STLB |
| 1,024 | 14.49 | 12.13 | 1.19× | Hits L3 cache |
| 2,048 | 16.54 | 13.03 | 1.27× | Hits L3 cache |
| **4,096** | **48.75** | **18.78** | **2.60×** | **Sweet spot:** inside 6 MiB L3, exceeds 4 MiB 4 KiB STLB |
| 8,192 | 90.98 | 77.06 | 1.18× | Past 6 MiB L3 — DRAM dominates; saves ~14 ns/hop |
| 16,384 | 90.25 | 83.91 | 1.08× | DRAM-bound |
| 32,768 | 94.42 | 85.84 | 1.10× | DRAM-bound; saves ~8.6 ns/hop |
| 65,536 | 95.05 | 84.27 | 1.13× | DRAM-bound; saves ~10.8 ns/hop |

---

## 5. Hardware Counters (`perf stat`, 10,000,000 Hops on Core 3)

### 4 MiB Working Set (Peak Speedup Regime)
| Counter | 4 KiB Regular (`MADV_NOHUGEPAGE`) | 2 MiB HugeTLB | Comparison |
|---|---:|---:|---|
| `ns/hop` | 45.70 | **21.39** | **2.14× faster** |
| `dTLB-loads:u` | 11,149,373 | 11,141,354 | identical workload |
| `dTLB-load-misses:u` | 66,322 | **1,551** | **42.8× fewer misses** |
| `LLC-load-misses:u` | 4,120,695 | **1,220,164** | **3.38× fewer LLC misses** |
| `minor-faults:u` | 1,291 | **267** | **4.8× fewer faults** |

### 32 MiB Working Set (Past 6 MiB L3 Cache — Pure TLB Effect)
| Counter | 4 KiB Regular (`MADV_NOHUGEPAGE`) | 2 MiB HugeTLB | Comparison |
|---|---:|---:|---|
| `ns/hop` | 93.70 | **85.24** | **-8.46 ns/hop** |
| `dTLB-loads:u` | 13,592,297 | 13,575,012 | identical workload |
| `dTLB-load-misses:u` | **8,793,669** (64.7%) | **1,418** (0.01%) | **6,201× fewer misses** |
| `LLC-load-misses:u` | 10,037,025 | 10,051,171 | identical (~10M DRAM misses) |
| `minor-faults:u` | 8,906 | **731** | **12.2× fewer faults** |

### Honest Takeaways (HugeTLB)
- **HugeTLB is *not* free magic at small sizes:** at 64 KiB, 2 MiB measured `0.98×` (tie with 4 KiB).
- **At 4 MiB**, 4 KiB triggers both STLB pressure and higher LLC misses (page-table walk traffic + random physical page coloring in the 6 MiB L3), giving HugeTLB a **2.1–2.6×** speedup.
- **At 32 MiB**, LLC misses are identical (`10.04M` vs `10.05M`), cleanly isolating the **6,201× drop in `dTLB-load-misses`** (`8.79M` → `1,418`) and **~8.5 ns/hop** saved!
- *Note:* `perf stat` counts cover the entire process (including `build_random_cycle` setup), which is why `minor-faults:u` reflects program startup + mapping setup rather than just the hot chase loop.
