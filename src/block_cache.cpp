#include "lsm/block_cache.h"

#include <algorithm>
#include <bit>
#include <iterator>
#include <utility>

namespace lsm {

std::size_t ShardedLRUCache::KeyHash::operator()(
    const Key& key) const noexcept {
  // MurmurHash3's finalizer over both fields.
  std::uint64_t h = key.file_number * 0x9E3779B97F4A7C15ULL ^ key.offset;
  h ^= h >> 33;
  h *= 0xFF51AFD7ED558CCDULL;
  h ^= h >> 33;
  h *= 0xC4CEB9FE1A85EC53ULL;
  h ^= h >> 33;
  return static_cast<std::size_t>(h);
}

ShardedLRUCache::ShardedLRUCache(std::size_t capacity_bytes,
                                 std::size_t num_shards) {
  num_shards = std::bit_ceil(std::max<std::size_t>(num_shards, 1));
  shard_capacity_ = capacity_bytes / num_shards;
  shards_.reserve(num_shards);
  for (std::size_t i = 0; i < num_shards; ++i) {
    shards_.push_back(std::make_unique<Shard>());
  }
}

ShardedLRUCache::Shard& ShardedLRUCache::ShardFor(const Key& key) noexcept {
  // The top bits, since the map uses the low ones.
  const std::uint64_t hash = KeyHash()(key);
  const int bits = std::countr_zero(shards_.size());
  return *shards_[bits == 0 ? 0 : static_cast<std::size_t>(hash >> (64 - bits))];
}

ShardedLRUCache::Value ShardedLRUCache::Lookup(std::uint64_t file_number,
                                               std::uint64_t offset) {
  const Key key{file_number, offset};
  Shard& shard = ShardFor(key);
  {
    const std::lock_guard lock(shard.mutex);
    const auto it = shard.index.find(key);
    if (it != shard.index.end()) {
      shard.lru.splice(shard.lru.begin(), shard.lru, it->second);
      Value value = it->second->value;
      hits_.fetch_add(1, std::memory_order_relaxed);
      return value;
    }
  }
  misses_.fetch_add(1, std::memory_order_relaxed);
  return nullptr;
}

void ShardedLRUCache::Insert(std::uint64_t file_number, std::uint64_t offset,
                             Value value) {
  if (value == nullptr) {
    return;
  }
  const std::size_t charge = value->size() + kEntryOverhead;
  if (charge > shard_capacity_) {
    return;
  }
  const Key key{file_number, offset};
  Shard& shard = ShardFor(key);
  // Evicted values are destroyed after the lock is released.
  std::list<Entry> evicted;
  const std::lock_guard lock(shard.mutex);
  const auto existing = shard.index.find(key);
  if (existing != shard.index.end()) {
    shard.usage -= existing->second->charge;
    evicted.splice(evicted.end(), shard.lru, existing->second);
    shard.index.erase(existing);
  }
  shard.lru.push_front({key, std::move(value), charge});
  shard.index.emplace(key, shard.lru.begin());
  shard.usage += charge;
  while (shard.usage > shard_capacity_) {
    const auto oldest = std::prev(shard.lru.end());
    shard.usage -= oldest->charge;
    shard.index.erase(oldest->key);
    evicted.splice(evicted.end(), shard.lru, oldest);
  }
}

std::size_t ShardedLRUCache::usage() const {
  std::size_t total = 0;
  for (const auto& shard : shards_) {
    const std::lock_guard lock(shard->mutex);
    total += shard->usage;
  }
  return total;
}

std::size_t ShardedLRUCache::entries() const {
  std::size_t total = 0;
  for (const auto& shard : shards_) {
    const std::lock_guard lock(shard->mutex);
    total += shard->lru.size();
  }
  return total;
}

}  // namespace lsm
