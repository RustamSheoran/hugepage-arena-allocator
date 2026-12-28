#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>

namespace hugepage_arena {

inline constexpr std::size_t CacheLineSize = 64;
inline constexpr std::size_t CachePairSize = 128;

// Returns the byte offset needed to advance `ptr` up to the next multiple of
// `alignment`. Caller must ensure `std::has_single_bit(alignment)` is true.
[[nodiscard]] inline std::size_t align_padding(const void* ptr,
                                               std::size_t alignment) noexcept {
  const auto addr = reinterpret_cast<std::uintptr_t>(ptr);
  const std::size_t remainder =
      static_cast<std::size_t>(addr & (alignment - 1));
  return (remainder == 0) ? 0 : (alignment - remainder);
}

// Carves a `size`-byte span aligned to `alignment` from the front of
// `remaining`, advancing `remaining` past the carved region on success.
// Returns an empty span and leaves `remaining` unchanged on invalid arguments
// (`size == 0`, non-power-of-two `alignment`) or insufficient space.
[[nodiscard]] inline std::span<std::byte> slice_aligned(
    std::span<std::byte>& remaining, std::size_t size,
    std::size_t alignment = CacheLineSize) noexcept {
  if (size == 0 || !std::has_single_bit(alignment) || remaining.empty()) {
    return {};
  }

  const std::size_t padding = align_padding(remaining.data(), alignment);
  if (padding > remaining.size() || size > remaining.size() - padding) {
    return {};
  }

  std::span<std::byte> result = remaining.subspan(padding, size);
  remaining = remaining.subspan(padding + size);
  return result;
}

}  // namespace hugepage_arena
