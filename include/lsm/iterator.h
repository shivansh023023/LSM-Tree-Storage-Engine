#pragma once

#include <memory>
#include <string_view>
#include <vector>

#include "lsm/status.h"

namespace lsm {

// Forward iterator over (internal key, value) entries in InternalKey order.
//
// Starts out invalid. An error makes it invalid too, so check status() whenever
// Valid() turns false. A seek clears the error. Not thread-safe.
class Iterator {
 public:
  Iterator() = default;
  virtual ~Iterator() = default;
  Iterator(const Iterator&) = delete;
  Iterator& operator=(const Iterator&) = delete;

  [[nodiscard]] virtual bool Valid() const = 0;
  virtual void SeekToFirst() = 0;
  // Moves to the first entry >= `target`, an encoded internal key.
  virtual void Seek(std::string_view target) = 0;

  // These require Valid(). The views last at least until the iterator moves.
  virtual void Next() = 0;
  [[nodiscard]] virtual std::string_view key() const = 0;
  [[nodiscard]] virtual std::string_view value() const = 0;

  [[nodiscard]] virtual Status status() const = 0;
};

// Merges `children` into one sorted sequence. Nothing is dropped: entries with
// equal keys are all yielded, in the order of their children. An error in any
// child stops the merge at once.
[[nodiscard]] std::unique_ptr<Iterator> NewMergingIterator(
    std::vector<std::unique_ptr<Iterator>> children);

}  // namespace lsm
