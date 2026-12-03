#include "lsm/arena.h"

#include <cassert>
#include <cstdint>
#include <utility>

namespace lsm {

char* Arena::Allocate(std::size_t bytes, std::size_t align) {
  assert(align != 0 && (align & (align - 1)) == 0);
  assert(align <= alignof(std::max_align_t));

  // Large requests get their own block, which limits waste to a quarter of a
  // block. Fresh blocks are aligned for any fundamental type.
  if (bytes > kBlockSize / 4) {
    return NewBlock(bytes);
  }

  const std::size_t misaligned =
      reinterpret_cast<std::uintptr_t>(ptr_) & (align - 1);
  const std::size_t padding = misaligned == 0 ? 0 : align - misaligned;
  if (ptr_ == nullptr || bytes + padding > remaining_) {
    char* const block = NewBlock(kBlockSize);
    ptr_ = block + bytes;
    remaining_ = kBlockSize - bytes;
    return block;
  }
  char* const result = ptr_ + padding;
  ptr_ = result + bytes;
  remaining_ -= bytes + padding;
  return result;
}

char* Arena::NewBlock(std::size_t bytes) {
  std::unique_ptr<char[]> block(new char[bytes]);
  char* const result = block.get();
  blocks_.push_back(std::move(block));
  memory_usage_.fetch_add(bytes + sizeof(blocks_[0]),
                          std::memory_order_relaxed);
  return result;
}

}  // namespace lsm
