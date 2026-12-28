# Walkthrough: `tests/test_fixed_block_pool.cpp`

> Interview-ready reference explaining all 8 tests, exception rollback check, and `fork()` abort checks in [`tests/test_fixed_block_pool.cpp`](../../tests/test_fixed_block_pool.cpp).

---

## 1. Test Harness & Strict Flags

- Uses the same zero-dependency `CHECK` macro (works in Debug and Release) and `std::size_t` counters.
- Compiled in `CMakeLists.txt` with **`-Wsign-conversion`** enabled alongside `-Wall -Wextra -Wpedantic -Wconversion -Wshadow`.
- All tests run on stack-allocated `std::array<std::byte, ...>` buffers — proving `FixedBlockPool` is completely decoupled from `HugePageArena` and `mmap`, and ready for ASan/UBSan in Phase 5.

---

## 2. The 8 Tests (What Each Protects)

| # | Test | What it verifies |
|---|---|---|
| 1 | `test_empty_and_invalid_config` | Default-empty pool, empty span, `block_size == 0`, bad alignments (`0`, `3`, `48`), and undersized regions all leave `capacity() == 0` and return `InvalidIndex` / `nullptr`. |
| 2 | `test_stride_rounding_and_misaligned_base` | Confirms `block_size = 1, align = 1` rounds up to `4` bytes (intrusive `uint32_t` link); `block_size = 10, align = 8` rounds stride to `16`; misaligned `buf.data() + 5` with `align = 64` produces 7 properly 64-byte-aligned blocks (59 B start padding skipped). |
| 3 | `test_lazy_sequential_and_lifo_reuse` | Proves lazy high-water mark yields `0, 1, 2, 3`, freeing `1` then `3` pops `3` then `1` (LIFO), and the next fresh allocation resumes sequentially at `4`. |
| 4 | `test_exhaustion_and_recovery` | Stamps every live slot with a unique tag byte, exhausts the pool (`InvalidIndex` / `nullptr`), frees interior slots `2` and `5`, confirms live neighbors are untouched by intrusive free-list writes, and re-allocates `5` then `2`. |
| 5 | `test_pointer_api_and_nullptr` | Verifies `deallocate(nullptr)` is a safe no-op, `allocate()` matches `at(idx)`, and freeing via pointer immediately recycles that exact address. |
| 6 | `test_reset_and_move_semantics` | Verifies O(1) `reset()` restarts at index `0`, move construction zeroes the source, self-move (`pool = std::move(alias)`) preserves state, and move assignment replaces a live pool cleanly. |
| 7 | `test_typed_create_and_destroy` | Tracks live constructor/destructor counts across `create<Tracked>` / `destroy`, verifies `destroy(nullptr)` is safe, checks exhaustion doesn't construct, confirms `Oversized` (`128 B > 64 B`) and `OverAligned` (`alignof 64 > 16`) return `nullptr` with `used()` unchanged in both Debug and Release, and confirms a throwing constructor (`MaybeThrow`) rolls back the slot cleanly (`used() == 0`). |
| 8 | `test_debug_validation_checks` | Under `#ifndef NDEBUG`, forks child processes (`expect_abort`) to verify double-free by index, out-of-range index (`99`), misaligned pointer (`at(0) + 1`), and foreign pointer (`&foreign`) all abort with `SIGABRT`. |

---

## 3. How `expect_abort` Works

```cpp
// Inside test_fixed_block_pool.cpp
const pid_t pid = fork();
if (pid == 0) {
  // Redirect child stderr to /dev/null to keep test output clean.
  fn();
  _exit(0);
}
waitpid(pid, &status, 0);
return WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT;
```

- Flushes `std::cout` and `std::cerr` before `fork()` so buffered parent lines are never printed twice.
- Uses `_exit(0)` (not `exit(0)`) inside the child so parent stdio buffers/atexit handlers aren't flushed/run twice.
- Confirms the child specifically died from `SIGABRT` (fired by `assert()`), not an accidental crash or normal exit.

---

## 4. Verified Result

```text
[PASS] empty_and_invalid_config
[PASS] stride_rounding_and_misaligned_base
[PASS] lazy_sequential_and_lifo_reuse
[PASS] exhaustion_and_recovery
[PASS] pointer_api_and_nullptr
[PASS] reset_and_move_semantics
[PASS] typed_create_and_destroy
[PASS] debug_validation_checks

Summary: 8 passed, 0 failed
```

All 3 test suites (`hugepage_arena`, `monotonic_arena`, `fixed_block_pool` — **25 tests total**) pass under `ctest --test-dir build --output-on-failure`.
