# Walkthrough: `tests/test_integration.cpp`

> Interview-ready reference explaining how all 4 library components work together on real HugeTLB memory in [`tests/test_integration.cpp`](../../tests/test_integration.cpp).

---

## 1. Realistic Test Types

- **`ScratchEvent` (24 B):** Represents short-lived per-tick market-data events allocated in `MonotonicArena` and wiped via `reset()` at the end of every cycle.
- **`OrderNode` (64 B, `static_assert(sizeof(OrderNode) == 64)`):** Models `itch-xsk`'s cache-line-sized resting order node linked by **32-bit slab indices** (`prev_idx`, `next_idx`), stored in `FixedBlockPool`.
- **`make_arena(size_bytes)`:** Uses `FallbackPolicy::FallbackToRegularPages` + `PrefaultPolicy::TouchPages` so the suite runs in either host state (`HugePages_Total == 0` or reserved 2 MiB pages) and prints the actual backing used (`HugeTLB 2048 KiB` vs `regular 4 KiB`).

---

## 2. The 4 Integration Tests

| # | Test | What it verifies |
|---|---|---|
| 1 | `test_shared_sliced_arena` | Carves one 2 MiB `HugePageArena` via `slice_aligned` into 1 MiB (`CacheLineSize` = 64 B) for `MonotonicArena` and 1 MiB (`CachePairSize` = 128 B) for `FixedBlockPool`; proves regions are aligned and disjoint, and filling + resetting `MonotonicArena` never touches a live `OrderNode` in `FixedBlockPool`. |
| 2 | `test_separate_arenas` | Allocates two independent 2 MiB `HugePageArena` instances (one per allocator); proves they are disjoint and destroying `scratch_backing` early leaves `pool_backing` and its live `OrderNode` completely intact. |
| 3 | `test_market_data_cycle_simulation` | Runs 1,000 simulated feed cycles: allocates 32 `ScratchEvent`s per cycle in `MonotonicArena`, churns up to 128 persistent `OrderNode`s in `FixedBlockPool` tracked by `uint32_t` slab indices, resets `MonotonicArena` every cycle, verifies every resting order survives intact across 128 cycles, then cancels all remaining orders (`used() == 0`). |
| 4 | `test_pressure_and_recovery` | Exhausts `MonotonicArena` completely (256 × 4 KiB) and exhausts `FixedBlockPool` completely (16,384 × 64 B `OrderNode`s), resets scratch and confirms every single live pool slot stayed uncorrupted, then frees all 16,384 pool slots and verifies full recovery (`used() == 0`, `available() == capacity()`). |

---

## 3. Verified Result & Real Timing Lesson

```text
       backing: HugeTLB 2048 KiB
[PASS] shared_sliced_arena
[PASS] separate_arenas
[PASS] market_data_cycle_simulation
[PASS] pressure_and_recovery

Summary: 4 passed, 0 failed
```

- **Why `integration` took `1.26 sec` in Debug:** Freeing `16,384` slots one by one in `test_pressure_and_recovery` runs the Debug-only O(N) `is_in_free_list()` double-free walk `~134 million` times (`16,384 × 16,383 / 2`). In Release (`-DNDEBUG`), that check compiles out completely — validating **Decision #5A**.
- **All 4 test suites pass (`29` tests total).**
