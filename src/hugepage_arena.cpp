#include "hugepage_arena/hugepage_arena.hpp"

#include <sys/mman.h>
#include <unistd.h>

#include <bit>
#include <cstdio>

namespace hugepage_arena {

namespace {

bool is_supported_huge_page_size(std::size_t page_size) noexcept {
  if (page_size < 1024 || page_size % 1024 != 0) {
    return false;
  }

  char path[64]{};
  const int written = std::snprintf(path, sizeof(path),
                                    "/sys/kernel/mm/hugepages/hugepages-%zukB",
                                    page_size / 1024);
  if (written <= 0 || static_cast<std::size_t>(written) >= sizeof(path)) {
    return false;
  }
  return access(path, F_OK) == 0;
}

ArenaError validate_options(const CreateOptions& options) noexcept {
  if (options.size_bytes == 0) {
    return {ArenaErrorCode::InvalidSize, 0};
  }
  if (!std::has_single_bit(options.huge_page_size)) {
    return {ArenaErrorCode::InvalidPageSize, 0};
  }
  if (options.size_bytes % options.huge_page_size != 0) {
    return {ArenaErrorCode::InvalidSize, 0};
  }
  if (!is_supported_huge_page_size(options.huge_page_size)) {
    return {ArenaErrorCode::UnsupportedHugePageSize, 0};
  }
  return {};
}

}  // namespace

HugePageArena::HugePageArena(std::byte* data, std::size_t size,
                             std::size_t page_size, bool is_huge_page) noexcept
    : data_(data),
      size_(size),
      page_size_(page_size),
      is_huge_page_(is_huge_page) {
}

HugePageArena::~HugePageArena() noexcept {
  if (data_ != nullptr) {
    munmap(data_, size_);
  }
}

HugePageArena::HugePageArena(HugePageArena&& other) noexcept
    : data_(other.data_),
      size_(other.size_),
      page_size_(other.page_size_),
      is_huge_page_(other.is_huge_page_) {
  other.data_ = nullptr;
  other.size_ = 0;
  other.page_size_ = 0;
  other.is_huge_page_ = false;
}

HugePageArena& HugePageArena::operator=(HugePageArena&& other) noexcept {
  if (this == &other) {
    return *this;
  }

  if (data_ != nullptr) {
    munmap(data_, size_);
  }

  data_ = other.data_;
  size_ = other.size_;
  page_size_ = other.page_size_;
  is_huge_page_ = other.is_huge_page_;

  other.data_ = nullptr;
  other.size_ = 0;
  other.page_size_ = 0;
  other.is_huge_page_ = false;

  return *this;
}

CreateResult HugePageArena::create(const CreateOptions& options) noexcept {
  const ArenaError err = validate_options(options);
  if (err.code != ArenaErrorCode::Ok) {
    return {{}, err};
  }

  // Part 2b: mmap + fallback + prefault goes right here.
  return {};
}
}  // namespace hugepage_arena
