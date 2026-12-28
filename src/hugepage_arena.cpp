#include "hugepage_arena/hugepage_arena.hpp"

#include <sys/mman.h>

hugepage_arena::HugePageArenae(std::byte* data, std::size_t size,
                             std::size_t page_size, bool is_huge_page) noexcept
