#pragma once

#include <array>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <type_traits>

#include "lsm/arena.h"

namespace lsm {

// Ordered set of unique keys. `Less(a, b)` must be a strict weak ordering.
//
// Thread safety: inserts need external synchronization. Reads need none, even
// during an insert, because nodes are never changed or removed once linked and
// links are published with release stores.
//
// Nodes live in `arena`, which must outlive the list. Destructors of keys are
// never run, so Key must be trivially destructible.
template <typename Key, typename Less>
class SkipList {
  static_assert(std::is_trivially_destructible_v<Key>);
  static_assert(std::is_default_constructible_v<Key>);

  struct Node;

 public:
  static constexpr int kMaxHeight = 12;
  static constexpr std::uint64_t kDefaultSeed = 0x9E3779B97F4A7C15ULL;

  explicit SkipList(Arena* arena, Less less = Less(),
                    std::uint64_t seed = kDefaultSeed)
      : arena_(arena),
        less_(less),
        rng_state_(seed),
        head_(NewNode(Key{}, kMaxHeight)) {}

  SkipList(const SkipList&) = delete;
  SkipList& operator=(const SkipList&) = delete;

  // Returns false, leaving the list unchanged, if an equal key is present.
  [[nodiscard]] bool Insert(const Key& key) {
    std::array<Node*, kMaxHeight> prev;
    prev.fill(head_);
    Node* const found = FindGreaterOrEqual(key, &prev);
    if (found != nullptr && !less_(key, found->key)) {
      return false;
    }

    const int height = RandomHeight();
    Node* const node = NewNode(key, height);
    // A reader may see the new height before the links below are stored. It
    // then finds null links in the head and descends.
    if (height > max_height_.load(std::memory_order_relaxed)) {
      max_height_.store(height, std::memory_order_relaxed);
    }
    for (int level = 0; level < height; ++level) {
      const auto i = static_cast<std::size_t>(level);
      node->Link(level).store(
          prev[i]->Link(level).load(std::memory_order_relaxed),
          std::memory_order_relaxed);
      prev[i]->Link(level).store(node, std::memory_order_release);
    }
    return true;
  }

  [[nodiscard]] bool Contains(const Key& key) const {
    const Node* const node = FindGreaterOrEqual(key, nullptr);
    return node != nullptr && !less_(key, node->key);
  }

  // Usage of the whole arena, including data that keys point to in it.
  [[nodiscard]] std::size_t ApproximateMemoryUsage() const noexcept {
    return arena_->MemoryUsage();
  }

  // Must not outlive the list. Starts out invalid.
  class Iterator {
   public:
    explicit Iterator(const SkipList* list) noexcept : list_(list) {}

    [[nodiscard]] bool Valid() const noexcept { return node_ != nullptr; }

    // key() and Next() require Valid().
    [[nodiscard]] const Key& key() const noexcept {
      assert(Valid());
      return node_->key;
    }
    void Next() noexcept {
      assert(Valid());
      node_ = node_->Next(0);
    }

    // Moves to the first key >= target, or past the end.
    void Seek(const Key& target) {
      node_ = list_->FindGreaterOrEqual(target, nullptr);
    }
    void SeekToFirst() noexcept { node_ = list_->head_->Next(0); }

   private:
    const SkipList* list_;
    const Node* node_ = nullptr;
  };

 private:
  using AtomicLink = std::atomic<Node*>;

  // Followed in memory by one AtomicLink per level.
  struct alignas(AtomicLink) Node {
    explicit Node(const Key& k) : key(k) {}

    AtomicLink& Link(int level) noexcept {
      return std::launder(reinterpret_cast<AtomicLink*>(this + 1))[level];
    }
    Node* Next(int level) const noexcept {
      return std::launder(reinterpret_cast<const AtomicLink*>(this + 1))[level]
          .load(std::memory_order_acquire);
    }

    const Key key;
  };

  Node* NewNode(const Key& key, int height) {
    const auto links = static_cast<std::size_t>(height);
    char* const mem = arena_->Allocate(
        sizeof(Node) + links * sizeof(AtomicLink), alignof(Node));
    Node* const node = new (mem) Node(key);
    char* link = mem + sizeof(Node);
    for (std::size_t i = 0; i < links; ++i, link += sizeof(AtomicLink)) {
      new (link) AtomicLink(nullptr);
    }
    return node;
  }

  // First node with key >= target, or null. If `prev` is given, stores the last
  // node before target at each level in use.
  Node* FindGreaterOrEqual(const Key& target,
                           std::array<Node*, kMaxHeight>* prev) const {
    Node* node = head_;
    int level = max_height_.load(std::memory_order_relaxed) - 1;
    while (true) {
      Node* const next = node->Next(level);
      if (next != nullptr && less_(next->key, target)) {
        node = next;
        continue;
      }
      if (prev != nullptr) {
        (*prev)[static_cast<std::size_t>(level)] = node;
      }
      if (level == 0) {
        return next;
      }
      --level;
    }
  }

  // Each further level has probability 1/4.
  int RandomHeight() noexcept {
    std::uint64_t bits = NextRandom();
    int height = 1;
    while (height < kMaxHeight && (bits & 3) == 0) {
      ++height;
      bits >>= 2;
    }
    return height;
  }

  // SplitMix64: valid for any seed, and the same on every platform.
  std::uint64_t NextRandom() noexcept {
    rng_state_ += 0x9E3779B97F4A7C15ULL;
    std::uint64_t z = rng_state_;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
  }

  Arena* const arena_;
  const Less less_;
  std::uint64_t rng_state_;
  Node* const head_;
  std::atomic<int> max_height_{1};
};

}  // namespace lsm
