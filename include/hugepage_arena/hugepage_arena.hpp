#pragma once

#include <cstddef>
#include <span>

namespace hugepage_arena {

inline constexpr std::size_t kDefaultHugePageSize = 2ULL * 1024ULL * 1024ULL;

enum class FallbackPolicy {
  StrictHugeTLB,
  FallbackToRegularPages,
};

enum class PrefaultPolicy {
  None,
  TouchPages,
  ZeroFill,
};

enum class ArenaErrorCode {
  Ok,
  InvalidSize,
  InvalidPageSize,
  UnsupportedHugePageSize,
  MappingFailed,
};

struct ArenaError {
  ArenaErrorCode code = ArenaErrorCode::Ok;
  int sys_errno = 0;
};

struct CreateOptions {
  std::size_t size_bytes = 0;
  std::size_t huge_page_size = kDefaultHugePageSize;
  FallbackPolicy fallback = FallbackPolicy::StrictHugeTLB;
  PrefaultPolicy prefault = PrefaultPolicy::TouchPages;
};

struct CreateResult;

class HugePageArena {
 public:
  HugePageArena() noexcept = default;
  ~HugePageArena() noexcept;

  HugePageArena(const HugePageArena&) = delete;
  HugePageArena& operator=(const HugePageArena&) = delete;

  HugePageArena(HugePageArena&& other) noexcept;
  HugePageArena& operator=(HugePageArena&& other) noexcept;

  [[nodiscard]] static CreateResult create(
      const CreateOptions& options) noexcept;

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

 private:
  HugePageArena(std::byte* data, std::size_t size, std::size_t page_size,
                bool is_huge_page) noexcept;

  std::byte* data_ = nullptr;
  std::size_t size_ = 0;
  std::size_t page_size_ = 0;
  bool is_huge_page_ = false;
};

struct CreateResult {
  HugePageArena arena{};
  ArenaError error{};

  [[nodiscard]] explicit operator bool() const noexcept {
    return error.code == ArenaErrorCode::Ok;
  }
};

}  // namespace hugepage_arena
