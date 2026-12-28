#pragma once

#include <bit>
#include <cstddef>
#include <span>

#include "hugepage_arena/slice.hpp"

namespace hugepage_arena {

// Non-owning, O(1) bump-pointer allocator over caller-supplied memory.
// Performs zero system calls in `allocate()` and `reset()`.
//
// Lifetime contract: `reset()` simply rewinds the offset cursor to zero and
// does NOT invoke destructors. Callers storing non-trivially-destructible
// objects must destroy them explicitly before calling `reset()`.
class MonotonicArena {
 public:
  MonotonicArena() noexcept = default;

  explicit MonotonicArena(std::span<std::byte> region) noexcept
      : base_(region.data()), capacity_(region.data() != nullptr ? region.size() : 0) {}

  ~MonotonicArena() noexcept = default;

  MonotonicArena(const MonotonicArena&) = delete;
  MonotonicArena& operator=(const MonotonicArena&) = delete;

  MonotonicArena(MonotonicArena&& other) noexcept
      : base_(other.base_), capacity_(other.capacity_), offset_(other.offset_) {
    other.base_ = nullptr;
    other.capacity_ = 0;
    other.offset_ = 0;
  }

  MonotonicArena& operator=(MonotonicArena&& other) noexcept {
    if (this == &other) {
      return *this;
    }

    base_ = other.base_;
    capacity_ = other.capacity_;
    offset_ = other.offset_;

    other.base_ = nullptr;
    other.capacity_ = 0;
    other.offset_ = 0;

    return *this;
  }

  // Allocates `size` bytes aligned to `alignment` (must be a non-zero power of
  // two). Returns `nullptr` without modifying `used()` on `size == 0`, invalid
  // alignment, overflow, or insufficient remaining capacity.
  [[nodiscard]] void* allocate(std::size_t size,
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

  // Constant-time bulk reset. Does not invoke object destructors.
  void reset() noexcept { offset_ = 0; }

  [[nodiscard]] std::size_t used() const noexcept { return offset_; }
  [[nodiscard]] std::size_t remaining() const noexcept { return capacity_ - offset_; }
  [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }

  [[nodiscard]] std::byte* data() noexcept { return base_; }
  [[nodiscard]] const std::byte* data() const noexcept { return base_; }

 private:
  std::byte* base_ = nullptr;
  std::size_t capacity_ = 0;
  std::size_t offset_ = 0;
};

}  // namespace hugepage_arena
