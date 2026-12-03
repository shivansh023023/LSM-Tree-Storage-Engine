#pragma once

#include <atomic>
#include <cstddef>
#include <memory>
#include <vector>

namespace lsm {

// Bump allocator. Memory is freed all at once, when the arena is destroyed.
// One thread may allocate at a time; MemoryUsage() is safe from any thread.
class Arena {
 public:
  Arena() = default;
  Arena(const Arena&) = delete;
  Arena& operator=(const Arena&) = delete;

  // `align` must be a power of two, at most alignof(std::max_align_t).
  [[nodiscard]] char* Allocate(std::size_t bytes, std::size_t align = 1);

  // Bytes reserved from the heap, plus bookkeeping.
  [[nodiscard]] std::size_t MemoryUsage() const noexcept {
    return memory_usage_.load(std::memory_order_relaxed);
  }

 private:
  static constexpr std::size_t kBlockSize = 4096;

  char* NewBlock(std::size_t bytes);

  char* ptr_ = nullptr;
  std::size_t remaining_ = 0;
  std::vector<std::unique_ptr<char[]>> blocks_;
  std::atomic<std::size_t> memory_usage_{0};
};

}  // namespace lsm
