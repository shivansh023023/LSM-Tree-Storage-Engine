#include "lsm/db_iterator.h"

#include <cassert>
#include <string>
#include <string_view>
#include <utility>

namespace lsm {
namespace {

class DBIterator final : public Iterator {
 public:
  DBIterator(std::unique_ptr<Iterator> input, SequenceNumber snapshot_seq,
             std::shared_ptr<const void> pinned)
      : pinned_(std::move(pinned)),
        input_(std::move(input)),
        snapshot_seq_(snapshot_seq) {}

  [[nodiscard]] bool Valid() const override { return valid_; }
  [[nodiscard]] Status status() const override {
    return status_.ok() ? input_->status() : status_;
  }

  void SeekToFirst() override {
    input_->SeekToFirst();
    Start();
  }

  void Seek(std::string_view user_key) override {
    input_->Seek(LookupKey(user_key, snapshot_seq_).internal_key());
    Start();
  }

  void Next() override {
    assert(valid_);
    input_->Next();
    FindNext();
  }

  [[nodiscard]] std::string_view key() const override {
    assert(valid_);
    return done_key_;
  }
  [[nodiscard]] std::string_view value() const override {
    assert(valid_);
    return input_->value();
  }

 private:
  void Start() {
    status_ = Status::OK();
    has_done_key_ = false;
    FindNext();
  }

  // Moves to the first live entry at or after the input's position.
  void FindNext() {
    valid_ = false;
    for (; input_->Valid(); input_->Next()) {
      ParsedInternalKey key;
      if (!ParseInternalKey(input_->key(), &key)) {
        status_ = Status::Corruption("malformed internal key");
        return;
      }
      if (key.sequence > snapshot_seq_ ||
          (has_done_key_ && key.user_key == done_key_)) {
        continue;
      }
      // The newest visible version decides; older ones are skipped.
      done_key_.assign(key.user_key);
      has_done_key_ = true;
      if (key.type == kTypeValue) {
        valid_ = true;
        return;
      }
    }
  }

  // Declared before input_, so destroyed after it.
  std::shared_ptr<const void> pinned_;
  std::unique_ptr<Iterator> input_;
  const SequenceNumber snapshot_seq_;
  Status status_;
  bool valid_ = false;
  bool has_done_key_ = false;
  std::string done_key_;  // Already decided; the current key while valid.
};

}  // namespace

std::unique_ptr<Iterator> NewDBIterator(std::unique_ptr<Iterator> input,
                                        SequenceNumber snapshot_seq,
                                        std::shared_ptr<const void> pinned) {
  return std::make_unique<DBIterator>(std::move(input), snapshot_seq,
                                      std::move(pinned));
}

}  // namespace lsm
