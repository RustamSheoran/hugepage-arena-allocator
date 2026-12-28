#pragma once

#include <algorithm>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <span>
#include <type_traits>
#include <utility>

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

  // Allocates a block index in O(1). Recycled slots are popped LIFO before
  // advancing the lazy high-water mark. Returns `InvalidIndex` when exhausted.
  [[nodiscard]] std::uint32_t allocate_index() noexcept {
    if (free_head_ != InvalidIndex) {
      const std::uint32_t idx = free_head_;
      free_head_ = read_next(idx);
      ++used_;
      return idx;
    }

    if (next_unused_ < capacity_) {
      const std::uint32_t idx = next_unused_++;
      ++used_;
      return idx;
    }

    return InvalidIndex;
  }

  // Returns a previously allocated index to the free list in O(1).
  // Debug builds validate bounds and detect double frees; Release builds
  // have zero validation overhead (caller contract).
  void deallocate_index(std::uint32_t idx) noexcept {
#ifndef NDEBUG
    assert(idx < next_unused_ && "deallocate_index: index out of range or never allocated");
    assert(!is_in_free_list(idx) && "deallocate_index: double free detected");
#endif
    write_next(idx, free_head_);
    free_head_ = idx;
    --used_;
  }

  [[nodiscard]] std::byte* at(std::uint32_t idx) noexcept {
    assert(idx < capacity_ && "at: index out of range");
    return base_ + static_cast<std::size_t>(idx) * stride_;
  }

  [[nodiscard]] const std::byte* at(std::uint32_t idx) const noexcept {
    assert(idx < capacity_ && "at: index out of range");
    return base_ + static_cast<std::size_t>(idx) * stride_;
  }

  // Convenience pointer API layered directly over the index primitives.
  [[nodiscard]] void* allocate() noexcept {
    const std::uint32_t idx = allocate_index();
    return (idx == InvalidIndex) ? nullptr : at(idx);
  }

  // Safe no-op on `nullptr`. Debug builds reject foreign or misaligned pointers
  // using uintptr_t comparisons (avoiding UB from subtracting unrelated pointers).
  void deallocate(void* ptr) noexcept {
    if (ptr == nullptr) {
      return;
    }

    const auto addr = reinterpret_cast<std::uintptr_t>(ptr);
    const auto base_addr = reinterpret_cast<std::uintptr_t>(base_);
#ifndef NDEBUG
    assert(base_ != nullptr && "deallocate: pool is empty");
    assert(addr >= base_addr && "deallocate: pointer precedes pool base");
#endif
    const std::size_t offset = static_cast<std::size_t>(addr - base_addr);
#ifndef NDEBUG
    assert(offset % stride_ == 0 && "deallocate: pointer is not aligned to block stride");
    assert(offset / stride_ < next_unused_ && "deallocate: pointer out of pool bounds");
#endif
    deallocate_index(static_cast<std::uint32_t>(offset / stride_));
  }

  // Constant-time bulk reset. Does not invoke object destructors.
  void reset() noexcept {
    next_unused_ = 0;
    free_head_ = InvalidIndex;
    used_ = 0;
  }

  // Typed object-lifetime helpers layered over the raw pool.
  // Requires `sizeof(T) <= block_size()` and `alignof(T) <= block_alignment()`.
  template <typename T, typename... Args>
  [[nodiscard]] T* create(Args&&... args) noexcept(std::is_nothrow_constructible_v<T, Args...>) {
    assert(sizeof(T) <= block_size_ && "create<T>: T exceeds pool block_size");
    assert(alignof(T) <= block_alignment_ && "create<T>: T exceeds pool block_alignment");

    const std::uint32_t idx = allocate_index();
    if (idx == InvalidIndex) {
      return nullptr;
    }

    auto* slot = reinterpret_cast<T*>(at(idx));
#if defined(__cpp_exceptions)
    if constexpr (!std::is_nothrow_constructible_v<T, Args...>) {
      try {
        return std::construct_at(slot, std::forward<Args>(args)...);
      } catch (...) {
        deallocate_index(idx);
        throw;
      }
    }
#endif
    return std::construct_at(slot, std::forward<Args>(args)...);
  }

  template <typename T>
  void destroy(T* obj) noexcept {
    if (obj == nullptr) {
      return;
    }
    std::destroy_at(obj);
    deallocate(obj);
  }

  [[nodiscard]] std::size_t block_size() const noexcept { return block_size_; }
  [[nodiscard]] std::size_t block_alignment() const noexcept { return block_alignment_; }
  [[nodiscard]] std::size_t block_stride() const noexcept { return stride_; }
  [[nodiscard]] std::uint32_t capacity() const noexcept { return capacity_; }
  [[nodiscard]] std::uint32_t used() const noexcept { return used_; }
  [[nodiscard]] std::uint32_t available() const noexcept { return capacity_ - used_; }

  [[nodiscard]] std::byte* data() noexcept { return base_; }
  [[nodiscard]] const std::byte* data() const noexcept { return base_; }

 private:
  // memcpy avoids strict-aliasing UB on raw std::byte storage and compiles to
  // a single 32-bit load/store under optimization.
  [[nodiscard]] std::uint32_t read_next(std::uint32_t idx) const noexcept {
    std::uint32_t next = InvalidIndex;
    std::memcpy(&next, base_ + static_cast<std::size_t>(idx) * stride_, sizeof(next));
    return next;
  }

  void write_next(std::uint32_t idx, std::uint32_t next) noexcept {
    std::memcpy(base_ + static_cast<std::size_t>(idx) * stride_, &next, sizeof(next));
  }

#ifndef NDEBUG
  [[nodiscard]] bool is_in_free_list(std::uint32_t target) const noexcept {
    std::uint32_t curr = free_head_;
    std::uint32_t steps = 0;
    while (curr != InvalidIndex && steps <= capacity_) {
      if (curr == target) {
        return true;
      }
      curr = read_next(curr);
      ++steps;
    }
    return false;
  }
#endif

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
