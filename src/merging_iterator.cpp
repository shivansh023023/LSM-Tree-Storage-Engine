#include <algorithm>
#include <cassert>
#include <cstddef>
#include <utility>

#include "lsm/internal_key.h"
#include "lsm/iterator.h"

namespace lsm {
namespace {

class MergingIterator final : public Iterator {
 public:
  explicit MergingIterator(std::vector<std::unique_ptr<Iterator>> children)
      : children_(std::move(children)) {
    heap_.reserve(children_.size());
  }

  [[nodiscard]] bool Valid() const override { return !heap_.empty(); }
  [[nodiscard]] Status status() const override { return status_; }

  void SeekToFirst() override {
    for (const auto& child : children_) {
      child->SeekToFirst();
    }
    Rebuild();
  }

  void Seek(std::string_view target) override {
    if (target.size() < kTagSize) {
      Fail(Status::InvalidArgument("malformed internal key"));
      return;
    }
    for (const auto& child : children_) {
      child->Seek(target);
    }
    Rebuild();
  }

  void Next() override {
    assert(Valid());
    std::pop_heap(heap_.begin(), heap_.end(), After{this});
    Iterator& child = *children_[heap_.back()];
    child.Next();
    if (child.Valid()) {
      std::push_heap(heap_.begin(), heap_.end(), After{this});
      return;
    }
    heap_.pop_back();
    Status s = child.status();
    if (!s.ok()) {
      Fail(std::move(s));
    }
  }

  [[nodiscard]] std::string_view key() const override {
    assert(Valid());
    return children_[heap_.front()]->key();
  }
  [[nodiscard]] std::string_view value() const override {
    assert(Valid());
    return children_[heap_.front()]->value();
  }

 private:
  // Orders the heap so that the child with the smallest key is at the front.
  struct After {
    const MergingIterator* self;
    bool operator()(std::size_t a, std::size_t b) const {
      const int order = InternalKeyComparator().Compare(
          self->children_[a]->key(), self->children_[b]->key());
      return order != 0 ? order > 0 : a > b;
    }
  };

  void Rebuild() {
    status_ = Status::OK();
    heap_.clear();
    for (std::size_t i = 0; i < children_.size(); ++i) {
      if (children_[i]->Valid()) {
        heap_.push_back(i);
        continue;
      }
      Status s = children_[i]->status();
      if (!s.ok()) {
        Fail(std::move(s));
        return;
      }
    }
    std::make_heap(heap_.begin(), heap_.end(), After{this});
  }

  void Fail(Status s) {
    status_ = std::move(s);
    heap_.clear();
  }

  std::vector<std::unique_ptr<Iterator>> children_;
  std::vector<std::size_t> heap_;  // Indices of the valid children.
  Status status_;
};

}  // namespace

std::unique_ptr<Iterator> NewMergingIterator(
    std::vector<std::unique_ptr<Iterator>> children) {
  return std::make_unique<MergingIterator>(std::move(children));
}

}  // namespace lsm
