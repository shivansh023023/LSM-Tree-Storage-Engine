#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace lsm {

// A thread-safe LRU cache of verified data blocks, keyed by table file number
// and block offset. Split into shards, each with its own lock and an equal share
// of the capacity, so that concurrent readers rarely wait for each other.
//
// Values are shared: a block that a reader holds stays valid after eviction.
class ShardedLRUCache {
 public:
  using Value = std::shared_ptr<const std::string>;

  // Charged per entry on top of the block, for list and map nodes.
  static constexpr std::size_t kEntryOverhead = 128;

  // `num_shards` is rounded up to a power of two.
  explicit ShardedLRUCache(std::size_t capacity_bytes,
                           std::size_t num_shards = 16);
  ShardedLRUCache(const ShardedLRUCache&) = delete;
  ShardedLRUCache& operator=(const ShardedLRUCache&) = delete;

  // Null on a miss. A hit makes the entry the most recently used.
  [[nodiscard]] Value Lookup(std::uint64_t file_number, std::uint64_t offset);

  // Adds or replaces an entry, evicting the least recently used ones of its
  // shard as needed. An entry larger than a shard's capacity is not cached.
  void Insert(std::uint64_t file_number, std::uint64_t offset, Value value);

  [[nodiscard]] std::uint64_t hits() const noexcept {
    return hits_.load(std::memory_order_relaxed);
  }
  [[nodiscard]] std::uint64_t misses() const noexcept {
    return misses_.load(std::memory_order_relaxed);
  }
  // Bytes charged, including overhead.
  [[nodiscard]] std::size_t usage() const;
  [[nodiscard]] std::size_t entries() const;
  [[nodiscard]] std::size_t capacity() const noexcept {
    return shard_capacity_ * shards_.size();
  }

 private:
  struct Key {
    std::uint64_t file_number;
    std::uint64_t offset;
    friend bool operator==(const Key&, const Key&) = default;
  };
  struct KeyHash {
    std::size_t operator()(const Key& key) const noexcept;
  };
  struct Entry {
    Key key;
    Value value;
    std::size_t charge;
  };
  struct Shard {
    mutable std::mutex mutex;
    std::list<Entry> lru;  // Most recently used first.
    std::unordered_map<Key, std::list<Entry>::iterator, KeyHash> index;
    std::size_t usage = 0;
  };

  Shard& ShardFor(const Key& key) noexcept;

  std::size_t shard_capacity_;
  std::vector<std::unique_ptr<Shard>> shards_;
  std::atomic<std::uint64_t> hits_{0};
  std::atomic<std::uint64_t> misses_{0};
};

using BlockCache = ShardedLRUCache;

}  // namespace lsm
