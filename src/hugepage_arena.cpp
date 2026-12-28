#include "hugepage_arena/hugepage_arena.hpp"

#include <sys/mman.h>

namespace hugepage_arena {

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

CreateResult HugePageArena::create(const CreateOptions& /*options*/) noexcept {
  return {};
}
}  // namespace hugepage_arena
