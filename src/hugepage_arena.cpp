#include "hugepage_arena/hugepage_arena.hpp"

#include <linux/mman.h>
#include <sys/mman.h>
#include <unistd.h>

#include <bit>
#include <cerrno>
#include <cstdio>
#include <cstring>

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

int huge_page_flag(std::size_t page_size) noexcept {
  return std::countr_zero(page_size) << MAP_HUGE_SHIFT;
}

void prefault_region(std::byte* data, std::size_t size, std::size_t page_size,
                     PrefaultPolicy policy) noexcept {
  switch (policy) {
    case PrefaultPolicy::None:
      return;
    case PrefaultPolicy::TouchPages: {
      volatile std::byte* p = data;
      for (std::size_t offset = 0; offset < size; offset += page_size) {
        p[offset] = std::byte{0};
      }
      return;
    }
    case PrefaultPolicy::ZeroFill:
      std::memset(data, 0, size);
      return;
  }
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

  constexpr int kProt = PROT_READ | PROT_WRITE;
  constexpr int kBaseFlags = MAP_PRIVATE | MAP_ANONYMOUS;

  void* ptr = mmap(
      nullptr, options.size_bytes, kProt,
      kBaseFlags | MAP_HUGETLB | huge_page_flag(options.huge_page_size), -1, 0);
  int saved_errno = (ptr == MAP_FAILED) ? errno : 0;
  bool is_huge = (ptr != MAP_FAILED);
  std::size_t actual_page_size = options.huge_page_size;

  if (ptr == MAP_FAILED &&
      options.fallback == FallbackPolicy::FallbackToRegularPages) {
    ptr = mmap(nullptr, options.size_bytes, kProt, kBaseFlags, -1, 0);
    if (ptr == MAP_FAILED) {
      saved_errno = errno;
    } else {
      const long regular_page = sysconf(_SC_PAGESIZE);
      if (regular_page <= 0) {
        saved_errno = errno;
        munmap(ptr, options.size_bytes);
        return {{}, {ArenaErrorCode::MappingFailed, saved_errno}};
      }
      actual_page_size = static_cast<std::size_t>(regular_page);
      is_huge = false;
    }
  }

  if (ptr == MAP_FAILED) {
    return {{}, {ArenaErrorCode::MappingFailed, saved_errno}};
  }

  auto* bytes = static_cast<std::byte*>(ptr);
  prefault_region(bytes, options.size_bytes, actual_page_size,
                  options.prefault);

  return {HugePageArena(bytes, options.size_bytes, actual_page_size, is_huge),
          {}};
}
}  // namespace hugepage_arena
