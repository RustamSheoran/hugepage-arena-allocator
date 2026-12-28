#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>

#include "hugepage_arena/slice.hpp"

namespace hugepage_arena {

// Non-owning, O(1) fixed-size block pool over caller-supplied memory.
// Uses an intrusive uint32_t index free list with lazy high-water-mark
// initialization (slots 0..capacity-1 are handed out sequentially before
// recycled slots are popped LIFO from `free_head_`).
//
// `InvalidIndex` is reserved as the sentinel value, so a single pool holds at
// most `UINT32_MAX` blocks (indices 0 .. UINT32_MAX - 1).
class FixedBlockPool {
 public:
  static constexpr std::uint32_t InvalidIndex = std::numeric_limits<std::uint32_t>::max();

  FixedBlockPool() noexcept = default;

  FixedBlockPool(std::span<std::byte> region, std::size_t block_size,
                 std::size_t block_alignment = alignof(std::max_align_t)) noexcept {
    if (region.empty() || region.data() == nullptr || block_size == 0 ||
        !std::has_single_bit(block_alignment)) {
      return;
    }

    const std::size_t effective_align = std::max(block_alignment, alignof(std::uint32_t));
    const std::size_t min_size = std::max(block_size, sizeof(std::uint32_t));

    // Round `min_size` up to a multiple of `effective_align` without overflow.
    const std::size_t remainder = min_size & (effective_align - 1);
    const std::size_t stride_pad = (remainder == 0) ? 0 : (effective_align - remainder);
    if (stride_pad > std::numeric_limits<std::size_t>::max() - min_size) {
      return;
    }
    const std::size_t stride = min_size + stride_pad;

    const std::size_t start_pad = align_padding(region.data(), effective_align);
    if (start_pad >= region.size()) {
      return;
    }

    const std::size_t usable = region.size() - start_pad;
    const std::size_t raw_blocks = usable / stride;
    if (raw_blocks == 0) {
      return;
    }

    base_ = region.data() + start_pad;
    block_size_ = block_size;
    block_alignment_ = effective_align;
    stride_ = stride;
    capacity_ =
        static_cast<std::uint32_t>(std::min(raw_blocks, static_cast<std::size_t>(InvalidIndex)));
  }

  ~FixedBlockPool() noexcept = default;

  FixedBlockPool(const FixedBlockPool&) = delete;
  FixedBlockPool& operator=(const FixedBlockPool&) = delete;

  FixedBlockPool(FixedBlockPool&& other) noexcept
      : base_(other.base_),
        block_size_(other.block_size_),
        block_alignment_(other.block_alignment_),
        stride_(other.stride_),
        capacity_(other.capacity_),
        next_unused_(other.next_unused_),
        free_head_(other.free_head_),
        used_(other.used_) {
    other.clear_state();
  }

  FixedBlockPool& operator=(FixedBlockPool&& other) noexcept {
    if (this == &other) {
      return *this;
    }

    base_ = other.base_;
    block_size_ = other.block_size_;
    block_alignment_ = other.block_alignment_;
    stride_ = other.stride_;
    capacity_ = other.capacity_;
    next_unused_ = other.next_unused_;
    free_head_ = other.free_head_;
    used_ = other.used_;

    other.clear_state();
    return *this;
  }

  // Part 2: allocate_index, deallocate_index, at, allocate, deallocate, reset.
  // Part 3: typed create<T> / destroy helpers.

  [[nodiscard]] std::size_t block_size() const noexcept { return block_size_; }
  [[nodiscard]] std::size_t block_alignment() const noexcept { return block_alignment_; }
  [[nodiscard]] std::size_t block_stride() const noexcept { return stride_; }
  [[nodiscard]] std::uint32_t capacity() const noexcept { return capacity_; }
  [[nodiscard]] std::uint32_t used() const noexcept { return used_; }
  [[nodiscard]] std::uint32_t available() const noexcept { return capacity_ - used_; }

  [[nodiscard]] std::byte* data() noexcept { return base_; }
  [[nodiscard]] const std::byte* data() const noexcept { return base_; }

 private:
  void clear_state() noexcept {
    base_ = nullptr;
    block_size_ = 0;
    block_alignment_ = 0;
    stride_ = 0;
    capacity_ = 0;
    next_unused_ = 0;
    free_head_ = InvalidIndex;
    used_ = 0;
  }

  std::byte* base_ = nullptr;
  std::size_t block_size_ = 0;
  std::size_t block_alignment_ = 0;
  std::size_t stride_ = 0;
  std::uint32_t capacity_ = 0;
  std::uint32_t next_unused_ = 0;
  std::uint32_t free_head_ = InvalidIndex;
  std::uint32_t used_ = 0;
};

}  // namespace hugepage_arena
